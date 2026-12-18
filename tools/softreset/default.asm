; A cartridge that never wrote a vector: zplink gives it a default NMI handler (COP #$F8), so the reset button re-enters at `entry`.
; It counts its entries at $80:4000 and leaves a marker at $80:4010: Work RAM is kept across a soft reset, so the count is how a test sees it ran again.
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
