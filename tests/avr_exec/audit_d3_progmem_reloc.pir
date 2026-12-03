// EXPECT_RET: 0
// Regression D3: AVR PROGMEM (addrspace(1)) global with pointer relocations must
// be emitted in read-only .progmem.data (SHF_ALLOC without SHF_WRITE) in direct ELF mode.
target "avr-unknown-elf"

@ram_a    = data align 1 { i8 17, i8 25 }
@ram_b    = data align 1 { i8 30, i8 12 }
@rom_ptrs = data addrspace(1) align 1 { ptr @ram_a, ptr @ram_b }

func @read_via_progmem() -> i16 cc "internal" noinline nounwind {
.entry:
    %ptbl = addr @rom_ptrs
    %pa   = load.ptr %ptbl, align 1
    %p1   = ptr_add.iptr %ptbl, 2
    %pb   = load.ptr %p1, align 1
    %a0   = load.i8 %pa, align 1
    %pa1  = ptr_add.iptr %pa, 1
    %a1   = load.i8 %pa1, align 1
    %b0   = load.i8 %pb, align 1
    %pb1  = ptr_add.iptr %pb, 1
    %b1   = load.i8 %pb1, align 1
    %e0   = zext.i16 %a0
    %e1   = zext.i16 %a1
    %e2   = zext.i16 %b0
    %e3   = zext.i16 %b1
    %s0   = add.i16 %e0, %e1 [wrap]
    %s1   = add.i16 %e2, %e3 [wrap]
    %tot  = add.i16 %s0, %s1 [wrap]
    ret %tot
}

export func @main() -> i16 cc "c" nounwind {
.entry:
    %r  = call @read_via_progmem()
    %ok = cmp_eq.i16 %r, 84
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
