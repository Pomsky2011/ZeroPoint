; A cartridge with its own NMI handler (so zplink adds no default one): it counts its NMIs at $80:4100, then ends in COP #$F8 like the default one.
; Entries are counted at $80:4000 as in default.asm.
.org $8000
entry:
        sep #$30
        lda $804000
        clc
        adc #$01
        sta $804000
        lda #$A5
        sta $804010
spin:
        bra spin

.org $9000
nmi:
        sep #$30
        lda $804100
        clc
        adc #$01
        sta $804100
        cop #$F8

.org $FFFA
.word nmi
