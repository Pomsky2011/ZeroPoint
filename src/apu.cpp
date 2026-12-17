#include "apu.h"
#include "mod_nodiv.h"
#include <cstring>
#include <stdexcept>
#include <algorithm>
#include <cmath>
#include <iostream>

APU::APU()
    : pc(0), sp(0), rp(0), dp(0), db(0), flags(0), bf(false),
      romBank(0), ioBank(0),
      cycleCount(0), instructionCount(0), halted(false), fastMode(false)
{
    std::fill(std::begin(reserved2), std::end(reserved2), 0);
    reset();
}

APU::~APU() {
}

void APU::reset() {
    memory.fill(0);
    arom.fill(0);
    applyAudioRom();
    registers.fill(0);

    // A user-loaded internal BIOS (loadBIOS()) has no dedicated memory
    // region to preserve across the fill(0) above - APU memory is one flat
    // array, unlike the CPU's bank map - so it's kept separately and
    // reapplied here.
    if (!customBios.empty()) {
        std::memcpy(&memory[BIOS_BASE], customBios.data(), customBios.size());
    }

    hleMode = HleMode::None;
    hle = HleEngine();
    pc = 0x8000;  // Start at BIOS
    sp = 0x0000;  // Stack pointer (should be initialized by BSP instruction)
    rp = 0x80;
    dp = 0x00;
    db = 0x00;
    bf = false;
    flags = 0;

    romBank = 0;
    ioBank = 0;

    for (auto& loop : loops) {
        loop.active = false;
        loop.count = 0;
        loop.remaining = 0;
        loop.startAddress = 0;
        loop.endAddress = 0;
    }

    for (auto& func : functions) {
        func.defined = false;
        func.address = 0;
    }

    callStack.clear();

    cycleCount = 0;
    instructionCount = 0;
    halted = false;
    fastMode = false;

    resetMMP();
}

void APU::resetMMP() {
    for (auto& ch : mmpChannels) {
        ch.pitch = 0x1000;   // 1.0× speed
        ch.volume = 255;
        ch.pan = 128;        // center
        ch.reserved0 = 0;
        ch.stlAddress = 0;
        ch.samplePosition = 0;
        ch.active = false;
        ch.sampleDataAddress = 0;
        ch.loopAddress = 0;
        ch.oneShot = false;
        ch.sampleCache.clear();
        ch.sampleBank = 0;
    }

    stream = StreamPort{};
    stream.volume = 255;
    stream.pitch = 0x1000;
    std::fill(std::begin(reserved2), std::end(reserved2), 0);
}

void APU::loadROM(const uint8_t* data, size_t size, uint16_t address) {
    if (address >= AROM_BASE) {
        // Load into AROM
        size_t aromOffset = address - AROM_BASE;
        size_t copySize = std::min(size, AROM_SIZE - aromOffset);
        std::memcpy(&arom[aromOffset], data, copySize);
    } else {
        // Load into main memory
        size_t copySize = std::min(size, MEMORY_SIZE - address);
        std::memcpy(&memory[address], data, copySize);
    }
}

void APU::applyAudioRom() {
    const size_t banks = audioImage.size() / 12288;
    for (size_t k = 0; k < banks && k < AROM_BANKS; k++)
        std::memcpy(&arom[k * AROM_BANK_SIZE], &audioImage[k * 12288], 12288);
}

void APU::setAudioRom(const uint8_t* windows, size_t banks) {
    arom.fill(0);
    audioImage.assign(windows, windows + banks * 12288);
    applyAudioRom();
}

void APU::clearAudioRom() {
    if (audioImage.empty()) return;   // nothing was ever mapped: leave AROM exactly as it is
    audioImage.clear();
    arom.fill(0);
    memory[0x0080] = 0;               // the bank register went with it
}

void APU::clearBIOS() {
    customBios.clear();   // reset() zero-fills BIOS_BASE when there is none to reapply
}

void APU::loadBIOS(const uint8_t* data, size_t size) {
    hleBios = false;   // a real BIOS image runs as LLE
    hleMode = HleMode::None;
    size_t copySize = std::min(size, (size_t)BIOS_SIZE);
    customBios.assign(data, data + copySize);
    std::memcpy(&memory[BIOS_BASE], customBios.data(), customBios.size());
}

uint8_t APU::readByte(uint16_t address) {
    // AROM banking
    if (address >= AROM_BASE) {
        size_t aromOffset = (romBank * AROM_BANK_SIZE) + (address - AROM_BASE);
        if (aromOffset < AROM_SIZE) {
            return arom[aromOffset];
        }
        return 0;
    }

    // MMP registers (special handling for reads)
    if (address >= MMP_BASE && address < MMP_BASE + MMP_SIZE) {
        // Return current MMP state
        return memory[address];
    }

    return memory[address];
}

void APU::writeByte(uint16_t address, uint8_t value) {
    // ROM regions are read-only
    if ((address >= BIOS_BASE && address < BIOS_BASE + BIOS_SIZE) ||
        (address >= AROM_BASE)) {
        return;
    }

    if (writeHook) writeHook(writeHookCtx, address, value);

    // MMP registers (special handling for writes)
    // Register map:
    //   $0000-$001F  Pitch       ch0-15, 2 bytes each
    //   $0020-$002F  Volume      ch0-15, 1 byte each
    //   $0030-$003F  Pan         ch0-15, 1 byte each
    //   $0040-$004F  Reserved0   ch0-15, 1 byte each
    //   $0050-$006F  STL address ch0-15, 2 bytes each
    //   $0070-$007F  Reserved1   (global, 16 bytes)
    //   $0080-$00FF  Reserved2   (128 bytes)
    if (address >= MMP_BASE && address < MMP_BASE + MMP_SIZE) {
        memory[address] = value;

        // Pitch: $0000-$001F, 2 bytes per channel
        if (address < 0x0020 && (address & 1) == 1) {
            int channel = address / 2;
            if (channel < 16)
                mmpChannels[channel].pitch = readWord(address & ~1);
        }

        // Volume: $0020-$002F, 1 byte per channel
        else if (address >= 0x0020 && address < 0x0030) {
            int channel = address - 0x0020;
            mmpChannels[channel].volume = value;
        }

        // Pan: $0030-$003F, 1 byte per channel
        else if (address >= 0x0030 && address < 0x0040) {
            int channel = address - 0x0030;
            mmpChannels[channel].pan = value;
        }

        // Reserved0: $0040-$004F, 1 byte per channel (write through to memory only)
        else if (address >= 0x0040 && address < 0x0050) {
            int channel = address - 0x0040;
            mmpChannels[channel].reserved0 = value;
        }

        // Stream port: $0070-$007F
        else if (address >= 0x0070 && address < 0x0080) {
            writeStreamReg(address, value);
        }

        // AROM bank register: $0080, live only with a cartridge audio ROM (a bank above the last is ignored and reads back the bank that stayed selected)
        else if (address == 0x0080 && !audioImage.empty()) {
            setROMBank(value);
            memory[0x0080] = static_cast<uint8_t>(romBank);
        }

        // STL address: $0050-$006F, 2 bytes per channel
        else if (address >= 0x0050 && address < 0x0070 && (address & 1) == 1) {
            int channel = (address - 0x0050) / 2;
            if (channel < 16) {
                uint16_t stlAddr = readWord(address & ~1);
                bool addressChanged = (mmpChannels[channel].stlAddress != stlAddr);

                if (addressChanged) {
                    mmpChannels[channel].sampleCache.clear();
                    mmpChannels[channel].oneShot = false;
                    mmpChannels[channel].stlAddress = stlAddr;

                    if (stlAddr == 0) {
                        mmpChannels[channel].active = false;
                    } else {
                        mmpChannels[channel].active = true;
                        mmpChannels[channel].samplePosition = 0;
                        mmpChannels[channel].sampleBank = audioImage.empty() ? 0 : static_cast<uint8_t>(romBank);   // only meaningful (and only hashed) with an audio ROM

                        if (stlAddr >= STL_BASE && stlAddr < STL_BASE + STL_SIZE) {
                            mmpChannels[channel].sampleDataAddress = readWord(stlAddr);
                            mmpChannels[channel].loopAddress = readWord(stlAddr + 2);
                        }
                    }
                }
            }
        }

        return;
    }

    memory[address] = value;
}

uint16_t APU::readWord(uint16_t address) {
    uint8_t low = readByte(address);
    uint8_t high = readByte(address + 1);
    return (high << 8) | low;
}

void APU::writeWord(uint16_t address, uint16_t value) {
    writeByte(address, value & 0xFF);
    writeByte(address + 1, (value >> 8) & 0xFF);
}

uint8_t APU::getRegister(uint8_t reg) {
    return registers[reg];
}

void APU::setRegister(uint8_t reg, uint8_t value) {
    registers[reg] = value;
}

void APU::setROMBank(uint16_t bank) {
    if (bank < AROM_BANKS) {
        romBank = bank;
        if (!audioImage.empty()) memory[0x0080] = static_cast<uint8_t>(bank);   // the register reads the selected bank back
    }
}

void APU::setIOBank(uint16_t bank) {
    ioBank = bank;
}

void APU::writeDEF88186Input(uint16_t offset, uint8_t value) {
    if (offset < DEF88186_INPUT_SIZE) {
        memory[DEF88186_INPUT_BASE + offset] = value;
    }
}

void APU::step() {
    if (halted) {
        cycleCount += CYCLES_PER_INSTRUCTION;
        return;
    }

    if (hleBios && hleIntercept()) return;

    // Fetch instruction (16-bit big-endian)
    uint16_t instruction = (readByte(pc) << 8) | readByte(pc + 1);
    pc += 2;

    // Execute
    executeInstruction(instruction);

    // Each instruction takes CYCLES_PER_INSTRUCTION cycles (plus any NOP stall)
    cycleCount += CYCLES_PER_INSTRUCTION;
    instructionCount++;
}

void APU::run(uint64_t cycles) {
    uint64_t targetCycles = cycleCount + cycles;
    while (cycleCount < targetCycles && !halted) {
        step();
    }
}

void APU::executeInstruction(uint16_t instruction) {
    uint8_t opcode = (instruction >> 11) & 0x1F;  // 5-bit opcode
    uint16_t operand = instruction & 0x7FF;       // 11-bit operand

    switch (opcode) {
        case 0x00: execNOP(operand); break;
        case 0x01: execJMP(operand); break;
        case 0x02: {
            if (operand & 0x100) {
                // JZ — jump if register == 0
                uint8_t reg = (operand >> 10) & 1;
                bool mode   = (operand >> 9)  & 1;
                uint8_t offset = operand & 0xFF;
                if (registers[reg ? 1 : 0] == 0) {
                    pc = mode ? ((uint16_t)rp << 8) | offset : 0x8000 | offset;
                }
            } else {
                execJNZ(operand);
            }
            break;
        }
        case 0x03: {
            // SRP or SDP based on bit 8
            if (operand & 0x400) {  // Bit 10 set = SDP
                execSDP(operand);
            } else {  // SRP
                execSRP(operand);
            }
            break;
        }
        case 0x04: execNOR(operand); break;
        case 0x05: execAND(operand); break;
        case 0x06: execADD(operand); break;
        case 0x07: execSUB(operand); break;
        case 0x08: {
            // STA or STR based on bit 9
            if (operand & 0x200) {  // Bit 9 set = STA
                execSTA(operand);
            } else {  // STR
                execSTR(operand);
            }
            break;
        }
        case 0x09: {
            // LDA/STA via data pointer — bits 9-8 = subop
            uint8_t subop = (operand >> 8) & 0x03;
            bool regSel = (operand >> 10) & 1;  // 0=X, 1=Y
            uint16_t addr = ((uint16_t)dp << 8) | db;
            switch (subop) {
                case 0x00:  // LDA X/Y — load (dp:db) into register
                    registers[regSel ? 1 : 0] = readByte(addr);
                    break;
                case 0x01:  // STA X/Y — store register to (dp:db)
                    writeByte(addr, registers[regSel ? 1 : 0]);
                    break;
                case 0x02:  // STA $XX — store immediate to (dp:db)
                    writeByte(addr, operand & 0xFF);
                    break;
                default:
                    break;
            }
            break;
        }
        case 0x0A: execSCR(operand); break;
        case 0x0B: {
            uint8_t subop = (operand >> 8) & 0x07;
            uint8_t mask  = (operand >> 4) & 0x0F;
            switch (subop) {
                case 0x1:  // SFR — set flag register to value
                    flags = mask;
                    break;
                case 0x2:  // CF — clear flags by mask
                    flags &= ~mask;
                    break;
                case 0x3:  // SF — set flags by mask
                    flags |= mask;
                    break;
                case 0x4:  // STF — store flags in upper nybble of X/Y
                case 0x5: {
                    bool reg = (operand >> 8) & 1;
                    registers[reg ? 1 : 0] = (registers[reg ? 1 : 0] & 0x0F) | (flags << 4);
                    break;
                }
                default: break;
            }
            break;
        }
        case 0x0C: {
            uint8_t subop = (operand >> 8) & 0x07;
            switch (subop) {
                case 0x0: execZOR(operand); break;  // ZOR: zero register
                case 0x2: execZOA(operand); break;  // ZOA $XX: zero word at dp:XX
                case 0x3:                            // ZOA DP: zero byte at (dp:db)
                    writeByte(((uint16_t)dp << 8) | db, 0);
                    break;
                default: break;
            }
            break;
        }
        case 0x0D: {
            // LST or LFN based on bit 10
            if (operand & 0x400) {
                execLFN(operand);
            } else {
                execLST(operand);
            }
            break;
        }
        case 0x0E: execBRT(operand); break;
        case 0x0F: execBRP(operand); break;
        case 0x10: execADC(operand); break;
        case 0x11: execSBC(operand); break;
        case 0x12: {
            // BEQ or BNE based on bit 8
            if (operand & 0x100) {
                execBNE(operand);
            } else {
                execBEQ(operand);
            }
            break;
        }
        case 0x13: {
            // BLT or BGT based on bit 8
            if (operand & 0x100) {
                execBGT(operand);
            } else {
                execBLT(operand);
            }
            break;
        }
        case 0x14: execSDB(operand); break;
        case 0x15: execJMS(operand); break;
        case 0x16: execINC(operand); break;
        case 0x17: execSTACK(operand); break;
        case 0x18: {
            if (operand & 0x100) {
                // EXC — exchange X and Y
                uint8_t tmp = registers[0];
                registers[0] = registers[1];
                registers[1] = tmp;
            } else {
                // MOV src, dst — copy src register to dst register
                bool src = (operand >> 10) & 1;
                bool dst = (operand >> 9)  & 1;
                registers[dst ? 1 : 0] = registers[src ? 1 : 0];
            }
            break;
        }
        case 0x19: {
            // CME/CMN/CML/CMG based on bits 7-6
            uint8_t subOp = (operand >> 6) & 0x03;
            switch (subOp) {
                case 0: execCME(operand); break;
                case 1: execCMN(operand); break;
                case 2: execCMG(operand); break;
                case 3: execCML(operand); break;
            }
            break;
        }
        case 0x1B: {
            // XOR — same operand layout as CRB
            bool rx    = (operand >> 10) & 1;
            bool ry    = (operand >> 9)  & 1;
            bool toMem = (operand >> 8)  & 1;
            uint8_t result = registers[rx ? 1 : 0] ^ registers[ry ? 1 : 0];
            flags = result ? 0 : FLAG_Z;
            if (!toMem) {
                bool rz = (operand >> 7) & 1;
                registers[rz ? 1 : 0] = result;
            } else {
                writeByte(((uint16_t)dp << 8) | (operand & 0xFF), result);
            }
            break;
        }
        case 0x1D: {
            // STRX/STAX — indexed load/store: bit9 selects STAX(1)/STRX(0)
            if (operand & 0x200) {
                execSTAX(operand);
            } else {
                execSTRX(operand);
            }
            break;
        }
        case 0x1E: {
            // JMX/JSX — indexed jump: bit10 selects JSX(1, pushes return addr)/JMX(0)
            if (operand & 0x400) {
                execJSX(operand);
            } else {
                execJMX(operand);
            }
            break;
        }
        case 0x1A: {
            // CRB — conditional right/left shift via signed nybble
            bool inputReg = (operand >> 10) & 1;  // 0=X, 1=Y
            bool shiftReg = (operand >> 9)  & 1;  // 0=X, 1=Y
            bool toMem    = (operand >> 8)  & 1;  // 0=register, 1=memory

            uint8_t value = registers[inputReg ? 1 : 0];
            uint8_t raw   = registers[shiftReg ? 1 : 0] & 0x0F;
            int8_t  shift = (raw & 0x08) ? (int8_t)(raw | 0xF0) : (int8_t)raw;

            uint8_t result = (shift >= 0) ? (value >> shift) : (value << (-shift));
            flags = result ? 0 : FLAG_Z;

            if (!toMem) {
                bool outReg = (operand >> 7) & 1;
                registers[outReg ? 1 : 0] = result;
            } else {
                writeByte(((uint16_t)dp << 8) | (operand & 0xFF), result);
            }
            break;
        }
        default:
            // Unknown opcode, halt
            halted = true;
            break;
    }
}

// Instruction implementations

void APU::execNOP(uint16_t operand) {
    // NOP with stall: stall for operand cycles
    cycleCount += operand;
}

void APU::execJMP(uint16_t operand) {
    bool direction = (operand >> 9) & 1;  // Bit 9
    bool mode = (operand >> 8) & 1;        // Bit 8
    uint8_t offset = operand & 0xFF;

    // Push return address onto stack before jumping
    pushWord(pc);

    if ((operand & 0x300) == 0) {
        // Relative jump
        if (direction) {
            pc -= (offset * 2);  // Jump backward
        } else {
            pc += (offset * 2);  // Jump forward
        }
    } else {
        // Absolute jump
        if (mode) {
            pc = (rp << 8) | offset;  // Jump to $RPZZ
        } else {
            pc = 0x8000 | offset;     // Jump to $80ZZ (BIOS)
        }
    }
}

void APU::execJNZ(uint16_t operand) {
    uint8_t reg = (operand >> 10) & 0x01;
    bool mode = (operand >> 8) & 1;
    uint8_t offset = operand & 0xFF;

    if (registers[reg] != 0) {
        // Push return address only if jump is taken
        pushWord(pc);

        if (mode) {
            pc = (rp << 8) | offset;
        } else {
            pc = 0x8000 | offset;
        }
    }
}

void APU::execSRP(uint16_t operand) {
    rp = operand & 0xFF;
}

void APU::execSDP(uint16_t operand) {
    dp = operand & 0xFF;
}

void APU::execNOR(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool toMem = !(operand & 0x100);

    uint8_t result = ~(registers[regX] | registers[regY]);
    flags = result ? 0 : FLAG_Z;

    if (toMem) {
        uint8_t offset = operand & 0xFF;
        uint16_t address = (dp << 8) | offset;
        if (bf) {
            // High byte
            uint8_t low = readByte(address);
            writeWord(address, (result << 8) | low);
        } else {
            // Low byte
            uint8_t high = readByte(address + 1);
            writeWord(address, (high << 8) | result);
        }
    } else {
        uint8_t regZ = operand & 0x7F;
        registers[regZ] = result;
    }
}

void APU::execAND(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool toMem = !(operand & 0x100);

    uint8_t result = registers[regX] & registers[regY];
    flags = result ? 0 : FLAG_Z;

    if (toMem) {
        uint8_t offset = operand & 0xFF;
        uint16_t address = (dp << 8) | offset;
        if (bf) {
            uint8_t low = readByte(address);
            writeWord(address, (result << 8) | low);
        } else {
            uint8_t high = readByte(address + 1);
            writeWord(address, (high << 8) | result);
        }
    } else {
        uint8_t regZ = operand & 0x7F;
        registers[regZ] = result;
    }
}

void APU::execADD(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool toMem = !(operand & 0x100);

    uint16_t full = (uint16_t)registers[regX] + registers[regY];
    uint8_t result = full & 0xFF;
    flags = 0;
    if (!result)     flags |= FLAG_Z;
    if (full > 0xFF) flags |= FLAG_C;

    if (toMem) {
        uint8_t offset = operand & 0xFF;
        uint16_t address = (dp << 8) | offset;
        if (bf) {
            uint8_t low = readByte(address);
            writeWord(address, (result << 8) | low);
        } else {
            uint8_t high = readByte(address + 1);
            writeWord(address, (high << 8) | result);
        }
    } else {
        uint8_t regZ = operand & 0x7F;
        registers[regZ] = result;
    }
}

void APU::execSUB(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool toMem = !(operand & 0x100);

    uint8_t a = registers[regX], b = registers[regY];
    uint8_t result = a - b;
    flags = 0;
    if (!result) flags |= FLAG_Z;
    if (a < b)   flags |= FLAG_C | FLAG_L;
    if (a > b)   flags |= FLAG_G;

    if (toMem) {
        uint8_t offset = operand & 0xFF;
        uint16_t address = (dp << 8) | offset;
        if (bf) {
            uint8_t low = readByte(address);
            writeWord(address, (result << 8) | low);
        } else {
            uint8_t high = readByte(address + 1);
            writeWord(address, (high << 8) | result);
        }
    } else {
        uint8_t regZ = operand & 0x7F;
        registers[regZ] = result;
    }
}

void APU::execSTA(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t offset = operand & 0xFF;
    uint16_t address = (dp << 8) | offset;

    if (bf) {
        // Write to high byte
        uint8_t low = readByte(address);
        writeWord(address, (registers[regX] << 8) | low);
    } else {
        // Write to low byte
        uint8_t high = readByte(address + 1);
        writeWord(address, (high << 8) | registers[regX]);
    }
}

void APU::execSTR(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t offset = operand & 0xFF;
    uint16_t address = (dp << 8) | offset;

    if (bf) {
        // Read from high byte
        registers[regX] = readByte(address + 1);
    } else {
        // Read from low byte
        registers[regX] = readByte(address);
    }
}

void APU::execSCR(uint16_t operand) {
    uint8_t reg = (operand >> 10) & 0x01;
    uint8_t value = operand & 0xFF;
    registers[reg] = value;
}

void APU::execZOR(uint16_t operand) {
    uint8_t reg = operand & 0x3F;
    registers[reg] = 0;
}

void APU::execZOA(uint16_t operand) {
    uint8_t offset = operand & 0xFF;
    uint16_t address = (dp << 8) | offset;
    writeWord(address, 0);
}

void APU::execLST(uint16_t operand) {
    uint8_t loopId = (operand >> 6) & 0x0F;
    uint8_t count = operand & 0x3F;

    if (loopId < 16) {
        loops[loopId].active = true;
        loops[loopId].count = count;
        loops[loopId].remaining = count;
        loops[loopId].startAddress = pc;
    }
}

void APU::execLFN(uint16_t operand) {
    uint8_t loopId = (operand >> 6) & 0x0F;

    if (loopId < 16 && loops[loopId].active) {
        loops[loopId].endAddress = pc;

        if (loops[loopId].remaining > 0) {
            loops[loopId].remaining--;
            if (loops[loopId].remaining > 0) {
                pc = loops[loopId].startAddress;
            } else {
                loops[loopId].active = false;
            }
        }
    }
}

void APU::execBRT(uint16_t operand) {
    // Break from highest ID active loop
    int highestLoop = -1;
    for (int i = 15; i >= 0; i--) {
        if (loops[i].active) {
            highestLoop = i;
            break;
        }
    }

    if (highestLoop >= 0) {
        loops[highestLoop].active = false;
        pc = loops[highestLoop].endAddress + (operand * 2);
    }
}

void APU::execBRP(uint16_t operand) {
    (void)operand;  // Break to re-enter - implementation specific
}

void APU::execADC(uint16_t operand) {
    // ADC — add with carry
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool toMem   = !(operand & 0x100);

    uint16_t full = (uint16_t)registers[regX] + registers[regY] + ((flags & FLAG_C) ? 1 : 0);
    uint8_t result = full & 0xFF;
    flags = 0;
    if (!result)     flags |= FLAG_Z;
    if (full > 0xFF) flags |= FLAG_C;

    if (toMem) {
        uint16_t address = ((uint16_t)dp << 8) | (operand & 0xFF);
        writeByte(address, result);
    } else {
        registers[operand & 0x7F] = result;
    }
}

void APU::execSBC(uint16_t operand) {
    // SBC — subtract with borrow
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool toMem   = !(operand & 0x100);

    uint8_t a = registers[regX];
    uint8_t b = registers[regY] + ((flags & FLAG_C) ? 1 : 0);
    uint8_t result = a - b;
    flags = 0;
    if (!result) flags |= FLAG_Z;
    if (a < b)   flags |= FLAG_C | FLAG_L;
    if (a > b)   flags |= FLAG_G;

    if (toMem) {
        uint16_t address = ((uint16_t)dp << 8) | (operand & 0xFF);
        writeByte(address, result);
    } else {
        registers[operand & 0x7F] = result;
    }
}

void APU::execBEQ(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    uint8_t offset = operand & 0xFF;

    if (registers[regX] == registers[regY]) {
        pc = (rp << 8) | offset;
    }
}

void APU::execBNE(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    uint8_t offset = operand & 0xFF;

    if (registers[regX] != registers[regY]) {
        pc = (rp << 8) | offset;
    }
}

void APU::execBLT(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    uint8_t offset = operand & 0xFF;

    if (registers[regX] < registers[regY]) {
        pc = (rp << 8) | offset;
    }
}

void APU::execBGT(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    uint8_t offset = operand & 0xFF;

    if (registers[regX] > registers[regY]) {
        pc = (rp << 8) | offset;
    }
}

void APU::execSDB(uint16_t operand) {
    db = operand & 0xFF;
}

void APU::execJMS(uint16_t operand) {
    bool useDP  = (operand >> 10) & 1;
    bool doCall = (operand >> 9)  & 1;
    uint16_t target = useDP ? ((uint16_t)dp << 8) | db
                            : ((uint16_t)rp << 8) | (operand & 0xFF);
    if (doCall) pushWord(pc);
    pc = target;
}

void APU::execINC(uint16_t operand) {
    // Increment/Decrement: bit 10 = DEC(1)/INC(0), bits 9-8 = X(0)/Y(1)/DP(2)/SP(3)
    bool dec = (operand >> 10) & 1;
    uint8_t target = (operand >> 8) & 0x03;
    switch (target) {
        case 0: dec ? registers[0]-- : registers[0]++; break;
        case 1: dec ? registers[1]-- : registers[1]++; break;
        case 2: dec ? dp-- : dp++; break;
        case 3: dec ? sp-- : sp++; break;
    }
}

void APU::execWRH(uint16_t operand) {
    // reserved
    (void)operand;
}

void APU::execWRL(uint16_t operand) {
    // reserved
    (void)operand;
}

void APU::execCFN(uint16_t operand) {
    // reserved
    (void)operand;
}

void APU::execSTACK(uint16_t operand) {
    // Stack operations based on operand pattern
    // 10111 D SS 0 XXXXXXX
    bool D = (operand >> 10) & 1;
    uint8_t SS = (operand >> 8) & 3;

    if (!D) {
        if (operand & 0x200) {
            // sdp b,$XX — set byte b of data pointer (b=0: DB/low, b=1: DP/high)
            bool b = (operand >> 8) & 1;
            uint8_t value = operand & 0xFF;
            if (b) dp = value; else db = value;
        } else if ((operand & 0xFF) == 0x42) {
            // PODP: Pop 16-bit dp:db from stack
            db = popByte();
            dp = popByte();
        } else if ((operand & 0xFF) == 0x41) {
            // PUDP: Push 16-bit dp:db onto stack
            pushByte(dp);
            pushByte(db);
        } else if ((operand & 0xFF) == 0x40) {
            // RET: Pop 16-bit PC from stack
            pc = popWord();
        } else {
            // BSP: Build Stack Pointer from X (LSB) and Y (MSB)
            sp = registers[0] | (registers[1] << 8);
        }
    } else {
        // D=1: Push/Pop operations
        switch (SS) {
            case 0: // PUX: Push X
                pushByte(registers[0]);
                break;
            case 1: // PUY: Push Y
                pushByte(registers[1]);
                break;
            case 2: // POX: Pop to X
                registers[0] = popByte();
                break;
            case 3: // POY: Pop to Y
                registers[1] = popByte();
                break;
        }
    }
}

void APU::execCCF(uint16_t operand) {
    // reserved - opcode 0x18 available for redesign
    (void)operand;
}

void APU::execCME(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool direction = (operand >> 6) & 1;
    uint8_t offset = operand & 0x3F;

    uint8_t cma = registers[regX], cmb = registers[regY];
    flags = 0;
    if (cma == cmb) flags |= FLAG_Z;
    if (cma > cmb)  flags |= FLAG_G;
    if (cma < cmb)  flags |= FLAG_L;

    if (registers[regX] == registers[regY]) {
        if (direction) {
            pc -= (offset * 2);
        } else {
            pc += (offset * 2);
        }
    }
}

void APU::execCMN(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool direction = (operand >> 6) & 1;
    uint8_t offset = operand & 0x3F;

    uint8_t cma = registers[regX], cmb = registers[regY];
    flags = 0;
    if (cma == cmb) flags |= FLAG_Z;
    if (cma > cmb)  flags |= FLAG_G;
    if (cma < cmb)  flags |= FLAG_L;

    if (registers[regX] != registers[regY]) {
        if (direction) {
            pc -= (offset * 2);
        } else {
            pc += (offset * 2);
        }
    }
}

void APU::execCMG(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool direction = (operand >> 6) & 1;
    uint8_t offset = operand & 0x3F;

    uint8_t cma = registers[regX], cmb = registers[regY];
    flags = 0;
    if (cma == cmb) flags |= FLAG_Z;
    if (cma > cmb)  flags |= FLAG_G;
    if (cma < cmb)  flags |= FLAG_L;

    if (registers[regX] > registers[regY]) {
        if (direction) {
            pc -= (offset * 2);
        } else {
            pc += (offset * 2);
        }
    }
}

void APU::execCML(uint16_t operand) {
    uint8_t regX = (operand >> 10) & 0x01;
    uint8_t regY = (operand >> 9)  & 0x01;
    bool direction = (operand >> 6) & 1;
    uint8_t offset = operand & 0x3F;

    uint8_t cma = registers[regX], cmb = registers[regY];
    flags = 0;
    if (cma == cmb) flags |= FLAG_Z;
    if (cma > cmb)  flags |= FLAG_G;
    if (cma < cmb)  flags |= FLAG_L;

    if (registers[regX] < registers[regY]) {
        if (direction) {
            pc -= (offset * 2);
        } else {
            pc += (offset * 2);
        }
    }
}

void APU::execSTRX(uint16_t operand) {
    // Indexed load: dataReg = memory[(dp<<8) | registers[offsetReg]]
    uint8_t dataReg   = (operand >> 10) & 0x01;
    uint8_t offsetReg = (operand >> 8)  & 0x01;
    uint16_t address = ((uint16_t)dp << 8) | registers[offsetReg];
    registers[dataReg] = readByte(address);
}

void APU::execSTAX(uint16_t operand) {
    // Indexed store: memory[(dp<<8) | registers[offsetReg]] = dataReg
    uint8_t dataReg   = (operand >> 10) & 0x01;
    uint8_t offsetReg = (operand >> 8)  & 0x01;
    uint16_t address = ((uint16_t)dp << 8) | registers[offsetReg];
    writeByte(address, registers[dataReg]);
}

void APU::execJMX(uint16_t operand) {
    (void)operand;
    pc = ((uint16_t)registers[1] << 8) | registers[0];
}

void APU::execJSX(uint16_t operand) {
    (void)operand;
    uint16_t target = ((uint16_t)registers[1] << 8) | registers[0];
    pushWord(pc);
    pc = target;
}

// Stack operations

void APU::pushByte(uint8_t value) {
    writeByte(sp, value);
    sp++;
}

uint8_t APU::popByte() {
    sp--;
    return readByte(sp);
}

void APU::pushWord(uint16_t value) {
    // Push high byte first, then low byte
    pushByte((value >> 8) & 0xFF);
    pushByte(value & 0xFF);
}

uint16_t APU::popWord() {
    // Pop low byte first, then high byte
    uint8_t low = popByte();
    uint8_t high = popByte();
    return (high << 8) | low;
}

// MMP implementation (simplified for now)

void APU::updateMMP() {
    // Called at audio sample rate (e.g., 48kHz)
    // Advances all active channels by one sample; pitch is fixed-point (0x1000 = 1.0×)
    for (auto& ch : mmpChannels) {
        if (ch.active && ch.stlAddress != 0 && !ch.sampleCache.empty()) {
            ch.samplePosition += ch.pitch;
            uint32_t maxPosition = static_cast<uint32_t>(ch.sampleCache.size()) << 12;
            if (ch.samplePosition >= maxPosition) {
                if (ch.oneShot) {
                    // Stop, and clear the internal STL address so writing the
                    // same address again retriggers (the change check in
                    // writeByte compares against stlAddress).
                    ch.active = false;
                    ch.stlAddress = 0;
                    ch.samplePosition = 0;
                    continue;
                }
                uint32_t loopStart = loopStartSample(ch);
                uint32_t loopStartPos = loopStart << 12;
                ch.samplePosition = loopStartPos +
                    ZeroPoint::modU32(ch.samplePosition - loopStartPos, maxPosition - loopStartPos);
            }
        }
    }
    updateStream();
}

// Stream port register write; memory[address] already holds value (hardware-owned bytes are put back).
void APU::writeStreamReg(uint16_t address, uint8_t value) {
    auto syncPtr = [&](uint16_t reg, uint16_t v) { memory[reg] = v & 0xFF; memory[reg + 1] = v >> 8; };
    auto syncStatus = [&]() { memory[0x71] = (stream.underrun ? 1 : 0) | (stream.playing ? 2 : 0); };
    auto wrap = [&]() { if (stream.size) { stream.rd = static_cast<uint16_t>(ZeroPoint::modU32(stream.rd, stream.size)); stream.wr = static_cast<uint16_t>(ZeroPoint::modU32(stream.wr, stream.size)); } };

    switch (address) {
    case 0x70:
        stream.enable = value & 0x01;
        if (value & 0x02) {   // RESET: empty ring, clean status, restart the resampler
            stream.rd = stream.wr = 0;
            stream.frac = 0;
            stream.havePrev = false;
            stream.underrun = stream.playing = false;
            stream.outL = stream.outR = 0;
            syncPtr(0x76, 0);
            syncPtr(0x78, 0);
            syncStatus();
        }
        memory[0x70] = value & 0x01;
        break;
    case 0x71:
        if (value & 0x01) stream.underrun = false;
        syncStatus();
        break;
    case 0x73: stream.base = memory[0x72] | (memory[0x73] << 8); break;
    case 0x75:
        stream.size = memory[0x74] | (memory[0x75] << 8);
        wrap();
        syncPtr(0x76, stream.rd);
        syncPtr(0x78, stream.wr);
        break;
    case 0x76: case 0x77: syncPtr(0x76, stream.rd); break;   // read-only
    case 0x79:
        stream.wr = memory[0x78] | (memory[0x79] << 8);
        wrap();
        syncPtr(0x78, stream.wr);
        break;
    case 0x7B: stream.pitch = memory[0x7A] | (memory[0x7B] << 8); break;
    case 0x7C: stream.volume = value; break;
    default: break;
    }
}

// One output tick of the stream port: resample the ring at PITCH and publish the result for the mixer.
void APU::updateStream() {
    auto& st = stream;
    if (!st.enable || st.size < 4) {
        st.playing = false;
        memory[0x71] = st.underrun ? 1 : 0;
        st.outL = st.outR = 0;
        return;
    }

    uint32_t avail = ZeroPoint::modU32(static_cast<uint32_t>(st.wr) + st.size - st.rd, st.size);
    if (avail < 3) {
        st.underrun = true;
        st.playing = false;
        memory[0x71] = 1;
        st.outL = st.outR = 0;
        return;
    }
    st.playing = true;
    memory[0x71] = (st.underrun ? 1 : 0) | 2;

    auto frame = [&](uint32_t idx, int ch) {
        return static_cast<int8_t>(memory[(st.base + ZeroPoint::modU32(st.rd + idx, st.size) * 2 + ch) & 0xFFFF]);
    };
    int8_t cur[2] = {frame(0, 0), frame(0, 1)};
    int8_t prev[2] = {st.havePrev ? st.prevL : cur[0], st.havePrev ? st.prevR : cur[1]};
    int32_t out[2];
    for (int ch = 0; ch < 2; ch++)
        out[ch] = cubicInterpolate(prev[ch], cur[ch], frame(1, ch), frame(2, ch), st.frac & 0xFFF) * 256 * st.volume / 255;
    st.outL = out[0];
    st.outR = out[1];

    st.frac += st.pitch;
    while (st.frac >= 0x1000 && avail > 0) {
        st.frac -= 0x1000;
        st.prevL = frame(0, 0);
        st.prevR = frame(0, 1);
        st.havePrev = true;
        st.rd = static_cast<uint16_t>(ZeroPoint::modU32(st.rd + 1u, st.size));
        avail--;
    }
    if (st.frac >= 0x1000) st.frac &= 0xFFF;
    memory[0x76] = st.rd & 0xFF;
    memory[0x77] = st.rd >> 8;
}

// Sample index a looping channel wraps back to. An STL loop word of 0 means
// "loop the whole sample"; a loop word past the end is treated the same way
// rather than leaving a zero-length loop.
uint32_t APU::loopStartSample(const MMPChannel& ch) const {
    if (ch.loopAddress == 0 || ch.loopAddress >= ch.sampleCache.size())
        return 0;
    return ch.loopAddress;
}

int16_t APU::mixChannels(bool right) {
    int32_t mixed = 0;

    for (int i = 0; i < 16; i++) {
        auto& ch = mmpChannels[i];
        if (!ch.active || ch.stlAddress == 0)
            continue;

        processChannel(i);

        if (ch.sampleCache.empty())
            continue;

        // Neighbours for the cubic spline follow the playback path: past the
        // end a looping channel continues at its loop point, a one-shot holds
        // its last sample (not wraps to the start, which would click).
        size_t cacheSize = ch.sampleCache.size();
        size_t loopStart = loopStartSample(ch);
        auto advance = [&](size_t i) -> size_t {
            if (i + 1 < cacheSize) return i + 1;
            return ch.oneShot ? cacheSize - 1 : loopStart;
        };
        size_t idx  = ZeroPoint::modU32(ch.samplePosition >> 12, static_cast<uint32_t>(cacheSize));
        size_t prev = idx > 0 ? idx - 1 : (ch.oneShot || loopStart > 0 ? 0 : cacheSize - 1);
        size_t next = advance(idx);
        size_t next2 = advance(next);

        int8_t s0 = static_cast<int8_t>(ch.sampleCache[prev]);
        int8_t s1 = static_cast<int8_t>(ch.sampleCache[idx]);
        int8_t s2 = static_cast<int8_t>(ch.sampleCache[next]);
        int8_t s3 = static_cast<int8_t>(ch.sampleCache[next2]);

        uint32_t frac = ch.samplePosition & 0xFFF;
        int32_t interpolated = cubicInterpolate(s0, s1, s2, s3, frac);

        // Scale interpolated 8-bit-range sample to 16-bit (may exceed +/-128
        // range due to cubic overshoot; the final mix clamp below handles it)
        int32_t sample16 = interpolated * 256;

        // Apply volume (0 = silent, 255 = max)
        int32_t amplified = (sample16 * ch.volume) / 255;

        // Apply pan: pan=0 → full left, pan=128 → center, pan=255 → full right
        int32_t panGain = right ? ch.pan : (255 - ch.pan);
        mixed += (amplified * panGain) / 255;
    }

    mixed += right ? stream.outR : stream.outL;

    if (mixed > 32767)  mixed = 32767;
    if (mixed < -32768) mixed = -32768;
    return static_cast<int16_t>(mixed);
}

int16_t APU::getMixedSampleLeft()  { return mixChannels(false); }
int16_t APU::getMixedSampleRight() { return mixChannels(true);  }

void APU::processChannel(int channel) {
    auto& ch = mmpChannels[channel];

    // Load sample data from SST on first use. With a cartridge audio ROM the sample table is $9000-$FFFF in one piece: the SST, then the AROM window,
    // read from the bank that was selected when the channel started. Without one the table ends at $D000, as it always did.
    const bool hasAudio = !audioImage.empty();
    const uint32_t tableEnd = hasAudio ? 0x10000u : static_cast<uint32_t>(SST_BASE + SST_SIZE);
    if (ch.sampleCache.empty() &&
        ch.sampleDataAddress >= SST_BASE &&
        ch.sampleDataAddress < tableEnd) {

        uint32_t blockAddr = ch.sampleDataAddress;
        bool finalBlock = false;
        auto fetch = [&](uint32_t a) -> uint8_t {
            if (a < AROM_BASE) return readByte(static_cast<uint16_t>(a));
            const size_t off = static_cast<size_t>(ch.sampleBank) * AROM_BANK_SIZE + (a - AROM_BASE);
            return off < AROM_SIZE ? arom[off] : 0;
        };

        while (!finalBlock && blockAddr < tableEnd) {
            // SST block header byte 1 = (Y << 4) | L, with L = ZW00 (sst.txt):
            // bit 3 (Z) = play to the end once then stop, bit 2 (W) = final
            // block of the sector. Z is only honoured on the final block.
            uint8_t header1 = fetch(blockAddr + 1);
            finalBlock = (header1 & 0x04) != 0;
            if (finalBlock)
                ch.oneShot = (header1 & 0x08) != 0;

            for (int i = 0; i < 12; i++)
                ch.sampleCache.push_back(fetch(blockAddr + 4 + i));

            blockAddr += 16;
        }
    }
}

// Catmull-Rom cubic spline through s0..s3, interpolating between s1 and s2.
// frac is Q12 fixed-point (0..4095) position between s1 (frac=0) and s2 (frac=4096).
//
// Exact integer arithmetic, truncating toward zero: with t = frac/4096 the polynomial is
//   ((a0 t + a1) t + a2) t + a3,  a0 = N0/2, a1 = N1/2, a2 = N2/2, a3 = s1
// so the result is (N0 f^3 + N1 f^2 4096 + N2 f 4096^2 + 2 s1 4096^3) / (2 * 4096^3). It used to be float math,
// whose rounding (FMA contraction on ARM64, x87/SSE, libm) could flip the truncation by 1 LSB between hosts;
// the machine's audio has to be bit-identical everywhere.
int16_t APU::cubicInterpolate(int8_t s0, int8_t s1, int8_t s2, int8_t s3, uint32_t frac) {
    const int64_t f = frac;
    const int64_t n0 = -(int64_t)s0 + 3 * s1 - 3 * s2 + s3;
    const int64_t n1 = 2 * (int64_t)s0 - 5 * s1 + 4 * s2 - s3;
    const int64_t n2 = -(int64_t)s0 + s2;
    const int64_t num = n0 * f * f * f + n1 * f * f * 4096 + n2 * f * 4096 * 4096 + 2 * (int64_t)s1 * 4096 * 4096 * 4096;
    return static_cast<int16_t>(num / (2 * 4096LL * 4096 * 4096));
}

uint64_t APU::stateHash() const {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&h](const void* data, size_t n) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    };
    auto mixv = [&mix](auto v) { mix(&v, sizeof v); };
    mix(memory.data(), memory.size());
    mix(arom.data(), arom.size());
    if (!audioImage.empty()) mixv(audioImage.size());   // a cartridge audio ROM changes what the machine does, not just its AROM bytes
    mix(registers.data(), registers.size());
    mixv(pc); mixv(sp); mixv(rp); mixv(dp); mixv(db); mixv(flags); mixv(bf); mixv(romBank); mixv(ioBank);
    for (const LoopState& l : loops) { mixv(l.startAddress); mixv(l.endAddress); mixv(l.count); mixv(l.remaining); mixv(l.active); }
    for (const FunctionState& f : functions) { mixv(f.address); mixv(f.defined); }
    mixv(callStack.size());
    for (uint16_t v : callStack) mixv(v);
    mixv(cycleCount); mixv(instructionCount); mixv(halted); mixv(fastMode);
    for (const MMPChannel& c : mmpChannels) {
        mixv(c.pitch); mixv(c.volume); mixv(c.pan); mixv(c.reserved0); mixv(c.stlAddress); mixv(c.samplePosition);
        mixv(c.active); mixv(c.sampleDataAddress); mixv(c.loopAddress); mixv(c.oneShot);
        mixv(c.sampleCache.size()); mix(c.sampleCache.data(), c.sampleCache.size());
        if (c.sampleBank != 0) mixv(c.sampleBank);   // only with an audio ROM: a machine without one hashes as it did before
    }
    mixv(stream.enable); mixv(stream.base); mixv(stream.size); mixv(stream.rd); mixv(stream.wr); mixv(stream.pitch);
    mixv(stream.volume); mixv(stream.frac); mixv(stream.prevL); mixv(stream.prevR); mixv(stream.havePrev);
    mixv(stream.underrun); mixv(stream.playing); mixv(stream.outL); mixv(stream.outR);
    mixv(customBios.size()); mix(customBios.data(), customBios.size());
    mixv(hleBios); mixv(static_cast<int>(hleMode));
    for (const HleChannel& c : hle.ch) {
        mixv(c.stl); mixv(c.pending); mixv(c.live); mixv(c.force); mixv(c.pitch); mixv(c.vol); mixv(c.pan);
        mixv(c.wPitch); mixv(c.wVol); mixv(c.wPan);
        if (c.bank != 0xFF) mixv(c.bank);   // only a NOTEB sets it: every older score hashes as before
        for (int i = 0; i < 3; i++) { mixv(c.slideTicks[i]); mixv(c.slideDelta[i]); }
    }
    mixv(hle.ptr); mixv(hle.cnt); mixv(hle.waiting); mixv(hle.depth); mixv(hle.tick); mixv(hle.startCycle);
    if (hle.lastBank != 0xFF) mixv(hle.lastBank);                            // both only with an audio ROM
    if (hle.audioScore) { mixv(hle.audioScore); mixv(hle.scoreBank); }
    for (const auto& f : hle.frames) { mixv(f.ptr); mixv(f.count); mixv(f.started); }
    return h;
}
