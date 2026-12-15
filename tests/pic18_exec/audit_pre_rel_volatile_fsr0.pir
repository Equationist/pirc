; Regression: PIC18 volatile accesses through a pointer must never emit
; MOVF POSTINC0/POSTDEC0, W (spurious MMIO reads) when stepping FSR0 by +/-1 or +/-2.
.target "pic18-unknown-elf"

.proc @mmio_rw (%base: ptr) : i16, cc "c", nounwind, noinline
entry:
    %p0 = ptr_add.iptr %base, 0
    %p1 = ptr_add.iptr %base, 1
    %p2 = ptr_add.iptr %base, 2
    store.i8 11, %p0, align 1 [volatile]
    store.i8 22, %p1, align 1 [volatile]
    store.i8 33, %p2, align 1 [volatile]
    %v2 = load.i8 %p2, align 1 [volatile]
    %v1 = load.i8 %p1, align 1 [volatile]
    %v0 = load.i8 %p0, align 1 [volatile]
    %a = zext.i16 %v0
    %b = zext.i16 %v1
    %c = zext.i16 %v2
    %s0 = add.i16 %a, %b
    %s1 = add.i16 %s0, %c
    ret %s1
.endproc

.proc export @main () : i32, nounwind
entry:
    %buf = alloca.ptr 4, align 2
    %r = call @mmio_rw(%buf)
    %res = zext.i32 %r
    ret %res
.endproc
