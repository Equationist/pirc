// EXPECT_RET: 0
// V1-M2 AVR Flash PROGMEM test: addrspace(1) globals placed in .progmem.data
// and loaded via AVR `lpm` instruction (both 1-byte and 2-byte loads).
target "avr-unknown-elf"

@rom_u8  = data addrspace(1) align 1 { i8 11, i8 22, i8 33, i8 44 }
@rom_u16 = data addrspace(1) align 1 { i16 1000, i16 2000, i16 3000 }

func @sum_rom() -> i16 cc "internal" nounwind {
.entry:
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
    %s1 = add.i16 %e0, %e2 [wrap]
    %s2 = add.i16 %w0, %w1 [wrap]
    %tot = add.i16 %s1, %s2 [wrap]
    // 11 + 33 + 1000 + 2000 = 3044
    ret %tot
}

export func @main() -> i16 cc "c" nounwind {
.entry:
    %r = call @sum_rom()
    %ok = cmp_eq.i16 %r, 3044
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
