// MODE: HIR
// V1-M2: Storing to AVR read-only Flash ptr<1> is rejected.
target "avr-unknown-elf"
@rom = data addrspace(1) i16 = 42, align 1
export func @f() -> void {
.entry:
    %p = addr @rom
    store.i16 1, %p, align 1
    ret
}
