// Regression: i8051_isel DCE must not delete I8051_SYNTH_UDIVMOD_LEAD when quotient is unused.
target "i8051-unknown-elf"

@ga = global i16 = 1000, align 2
@gb = global i16 = 37, align 2

func @mod_with_dead_div(%a: i16, %b: i16) -> i16 noinline nounwind {
.entry:
    %q = div_u.i16 %a, %b
    %r = rem_u.i16 %a, %b [unsafe]
    ret %r
}

func @mod_with_dead_div_safe(%a: i16, %b: i16) -> i16 noinline nounwind {
.entry:
    %q = div_u.i16 %a, %b
    %r = rem_u.i16 %a, %b
    ret %r
}

func @main() -> i32 nounwind {
.entry:
    %pa = addr @ga
    %pb = addr @gb
    %a  = load.i16 %pa, align 2 [volatile]
    %b  = load.i16 %pb, align 2 [volatile]
    %r1 = call @mod_with_dead_div(%a, %b)
    %r2 = call @mod_with_dead_div_safe(100, 7)
    %s  = add.i16 %r1, %r2 [wrap]
    %r  = zext.i32 %s
    ret %r
}
