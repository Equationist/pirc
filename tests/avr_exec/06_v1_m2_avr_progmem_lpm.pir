; EXPECT_RET: 0
; V1-M2 AVR Flash PROGMEM test: addrspace(1) globals placed in .progmem.data
; and loaded via AVR `lpm` instruction (both 1-byte and 2-byte loads).
.target "avr-unknown-elf"

.rodata @rom_u8, addrspace 1, align 1
    .i8 11, 22, 33, 44
.enddata
.rodata @rom_u16, addrspace 1, align 1
    .i16 1000, 2000, 3000
.enddata

.proc @sum_rom () : i16, nounwind
entry:
    %p8 = addr @rom_u8
    %b0 = load.i8 %p8, align 1
    %p8_2 = ptr_add.iptr %p8, 2
    %b2 = load.i8 %p8_2, align 1
    %p16 = addr @rom_u16
    %w0 = load.i16 %p16, align 1
    %p16_1 = ptr_add.iptr %p16, 2
    %w1 = load.i16 %p16_1, align 1
    %e0 = zext.i16 %b0
    %e2 = zext.i16 %b2
    %s1 = add.i16 %e0, %e2
    %s2 = add.i16 %w0, %w1
    %tot = add.i16 %s1, %s2
    ret %tot
.endproc

.proc export @main () : i16, cc "c", nounwind
entry:
    %r = call @sum_rom()
    %ok = cmp_eq.i16 %r, 3044
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
