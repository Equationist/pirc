; Regression test for MSP430 ISel multi-step const ptr_add chain real-use tracking:
; Ensures Pass 2c pure DCE keeps the root base pointer of folded multi-step
; ptr_add(ptr_add(ptr_add(base, idx), +1), -1) chains alive.

.target "msp430-unknown-elf"

.data @buf, array(32, i8), align 2
    .zero
.enddata

.proc @write_chain (%base: ptr, %idx: i16, %val: i8) : void, cc "c", noinline
entry:
    %p0 = ptr_add.i16 %base, %idx
    %p1 = ptr_add.i16 %p0, 1
    %p2 = ptr_add.i16 %p1, -1
    store.i8 %val, %p2, align 1
    ret
.endproc

.proc @read_chain (%base: ptr, %idx: i16) : i8, cc "c", noinline
entry:
    %p0 = ptr_add.i16 %base, %idx
    %p1 = ptr_add.i16 %p0, 3
    %p2 = ptr_add.i16 %p1, -2
    %v  = load.i8 %p2, align 1
    ret %v
.endproc

.proc export @main () : i32, cc "c"
entry:
    %b = addr @buf
    call @write_chain(%b, 4, 0x5A)
    call @write_chain(%b, 5, 0x3C)
    %r0 = call @read_chain(%b, 3)
    %r1 = call @read_chain(%b, 4)
    %ok0 = cmp_eq.i8 %r0, 0x5A
    %ok1 = cmp_eq.i8 %r1, 0x3C
    %ok  = and.i8 %ok0, %ok1
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
