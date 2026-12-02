// Regression: i8051 byte-size upper bound for sar.i8 / sar.i16 must prevent rel8 branch overflow.
target "i8051-unknown-elf"

func @sar8_range(%c: i8, %a0: i8) -> i8 noinline nounwind {
.entry:
    %b = cmp_ne.i8 %c, 0
    br %b, .work, .done
.work:
    %s0 = sar.i8 %a0, 6 [mask]
    %s1 = sar.i8 %s0, 6 [mask]
    %s2 = sar.i8 %s1, 6 [mask]
    %s3 = sar.i8 %s2, 6 [mask]
    %s4 = sar.i8 %s3, 6 [mask]
    %s5 = sar.i8 %s4, 6 [mask]
    %s6 = sar.i8 %s5, 6 [mask]
    ret %s6
.done:
    ret 42
}

func @sar16_range(%c: i8, %a0: i16) -> i16 noinline nounwind {
.entry:
    %b = cmp_ne.i8 %c, 0
    br %b, .work, .done
.work:
    %s0 = sar.i16 %a0, 14 [mask]
    %s1 = sar.i16 %s0, 14 [mask]
    %s2 = sar.i16 %s1, 14 [mask]
    %s3 = sar.i16 %s2, 14 [mask]
    %s4 = sar.i16 %s3, 14 [mask]
    %s5 = sar.i16 %s4, 14 [mask]
    ret %s5
.done:
    ret 19
}

func @main() -> i32 nounwind {
.entry:
    %r1 = call @sar8_range(0, -100)
    %r2 = call @sar8_range(1, -100)
    %r3 = call @sar16_range(0, -10000)
    %r4 = call @sar16_range(1, -10000)
    %s1 = add.i8 %r1, %r2 [wrap]
    %s1w = zext.i16 %s1
    %s2 = add.i16 %r3, %r4 [wrap]
    %s3 = add.i16 %s1w, %s2 [wrap]
    %lo = and.i16 %s3, 255
    %r  = zext.i32 %lo
    ret %r
}
