; Regression: i8051 emit_trap_if_nz must check only 1 byte for 8-bit is_min_m1 in div_s/rem_s.
.target "i8051-unknown-elf"

.proc @sdiv_dirty_hi (%a: i16, %b: i16) : i16, nounwind, noinline
entry:
    %t0 = xor.i16 %a, 23040
    %t1 = xor.i16 %b, 15360
    %t2 = add.i16 %t0, %t1
    %q = div_s.i16 %a, %b
    %m = rem_s.i16 %a, %b
    %s0 = add.i16 %q, %m
    %s1 = add.i16 %s0, %t2
    ret %s1
.endproc

.proc @main () : i32, nounwind
entry:
    %r1 = call @sdiv_dirty_hi(12345, 7)
    %r2 = call @sdiv_dirty_hi(-12345, -7)
    %r3 = call @sdiv_dirty_hi(-32768, 2)
    %s0 = add.i16 %r1, %r2
    %s1 = add.i16 %s0, %r3
    %lo = and.i16 %s1, 255
    %r = zext.i32 %lo
    ret %r
.endproc
