#!/usr/bin/env sh
# The reset button as an NMI (docs/zpb-format.md "NMI reset"), end to end: three cartridges built with the real toolchain (cpuasm, zplink, zpbuild),
# run under the native HLE boot and under the real Boot ROM (when ZPbootROM's build/bootrom.bin exists):
#   default   no vectors in the program: zplink's default NMI handler (COP #$F8), the flag set by zpbuild
#   handler   its own NMI handler, which counts and then ends in COP #$F8
#   noflag    the default cartridge built --no-nmi-reset: the reset button runs the boot ROM again, as it always did
# Needs ZPdevtools built (ZPDEV, default ../ZPdevtools) and bin/test_soft_reset (ZP_BUILD, default build).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ZPDEV=${ZPDEV:-$ROOT/../ZPdevtools}
BUILD=${ZP_BUILD:-$ROOT/build}
BOOT=${BOOT:-$ROOT/../ZPbootROM/build/bootrom.bin}
WORK=$(mktemp -d)
for t in cpuasm zplink zpbuild; do [ -x "$ZPDEV/executables/$t" ] || { echo "missing $ZPDEV/executables/$t" >&2; exit 2; }; done
[ -x "$BUILD/bin/test_soft_reset" ] || { echo "missing $BUILD/bin/test_soft_reset" >&2; exit 2; }
for n in default handler; do
    "$ZPDEV/executables/cpuasm" "$ROOT/tools/softreset/$n.asm" "$WORK/$n.bin" > "$WORK/$n.log" 2>&1 || { cat "$WORK/$n.log"; exit 1; }
    "$ZPDEV/executables/zplink" -o "$WORK/$n.elf" --cpu "$WORK/$n.bin@0x8000" --entry 0x8000 > /dev/null || exit 1
    "$ZPDEV/executables/zpbuild" "$WORK/$n.elf" -o "$WORK/$n.zpb" --title "SOFT RESET $n" --dev ZP > /dev/null || exit 1
done
"$ZPDEV/executables/zpbuild" "$WORK/default.elf" -o "$WORK/noflag.zpb" --title "SOFT RESET noflag" --dev ZP --no-nmi-reset > /dev/null || exit 1
status=0
echo "== native HLE boot"
"$BUILD/bin/test_soft_reset" none "$WORK/default.zpb" "$WORK/handler.zpb" "$WORK/noflag.zpb" > "$WORK/hle.out" || status=1
grep -v "^ZeroPoint System\|^  Work RAM\|^  Shadow\|^  PPU Window\|^  APU Window\|^  I/O\|^  Boot ROM\|^  DMA:\|^Loaded\|^  Developer\|^  Size\|^  Entry\|^System reset" "$WORK/hle.out"
if [ -f "$BOOT" ]; then
    echo "== real Boot ROM"
    "$BUILD/bin/test_soft_reset" "$BOOT" "$WORK/default.zpb" "$WORK/handler.zpb" "$WORK/noflag.zpb" > "$WORK/real.out" || status=1
    grep -v "^ZeroPoint System\|^  Work RAM\|^  Shadow\|^  PPU Window\|^  APU Window\|^  I/O\|^  Boot ROM\|^  DMA:\|^Loaded\|^  Developer\|^  Size\|^  Entry\|^System reset" "$WORK/real.out"
    a=$(sed -n 's/.*entry point (NMI + COP #$F8 + service): \([0-9]*\) CPU cycles/\1/p' "$WORK/hle.out")
    b=$(sed -n 's/.*entry point (NMI + COP #$F8 + service): \([0-9]*\) CPU cycles/\1/p' "$WORK/real.out")
    if [ "$a" = "$b" ] && [ -n "$a" ]; then echo "  ok  : the HLE's COP #\$F8 costs what the real one does ($a cycles)"; else echo "  FAIL: COP #\$F8 costs $a cycles under the HLE and $b under the real Boot ROM (set COST_ENTER in src/system.cpp)"; status=1; fi
else
    echo "== real Boot ROM: SKIP (no $BOOT)"
fi
exit $status
