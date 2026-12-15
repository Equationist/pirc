; Regression: i8051_isel DCE must not delete I8051_SYNTH_UDIVMOD_LEAD when quotient is unused.
.target "i8051-unknown-elf"

.data @ga, i16, align 2
    .i16 1000
.enddata
.data @gb, i16, align 2
    .i16 37
.enddata

.proc @mod_with_dead_div (%a: i16, %b: i16) : i16, nounwind, noinline
entry:
    %q = div_u.i16 %a, %b
    %r = rem_u.i16 %a, %b [unsafe]
    ret %r
.endproc

.proc @mod_with_dead_div_safe (%a: i16, %b: i16) : i16, nounwind, noinline
entry:
    %q = div_u.i16 %a, %b
    %r = rem_u.i16 %a, %b
    ret %r
.endproc

.proc @main () : i32, nounwind
entry:
    %pa = addr @ga
    %pb = addr @gb
    %a = load.i16 %pa, align 2 [volatile]
    %b = load.i16 %pb, align 2 [volatile]
    %r1 = call @mod_with_dead_div(%a, %b)
    %r2 = call @mod_with_dead_div_safe(100, 7)
    %s = add.i16 %r1, %r2
    %r = zext.i32 %s
    ret %r
.endproc
