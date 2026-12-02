// Regression: call_indirect target register must not collide with pcopy_cyc_gp (I8051_R11).
target "i8051-unknown-elf"

sig @F2 = (i16, i16) -> i16 cc "c" nounwind
sig @F4 = (i16, i16, i16, i16) -> i16 nounwind

func @target2(%a: i16, %b: i16) -> i16 cc "c" noinline nounwind {
.entry:
    %t = shl.i16 %a, 2 [mask]
    %r = add.i16 %t, %b [wrap]
    ret %r
}

func @caller2(%a: i16, %b: i16, %fn: ptr) -> i16 cc "c" noinline nounwind {
.entry:
    %r = call_indirect @F2, %fn(%b, %a)
    ret %r
}

func @target4(%a: i16, %b: i16, %c: i16, %d: i16) -> i16 noinline nounwind {
.entry:
    %s1 = add.i16 %a, %b [wrap]
    %s2 = shl.i16 %c, 2 [mask]
    %s3 = add.i16 %s1, %s2 [wrap]
    %s4 = add.i16 %s3, %d [wrap]
    ret %s4
}

func @caller4(%a: i16, %b: i16, %c: i16, %d: i16, %fn: ptr) -> i16 noinline nounwind {
.entry:
    %r = call_indirect @F4, %fn(%b, %a, %d, %c)
    ret %r
}

func @main() -> i32 nounwind {
.entry:
    %fp2 = addr @target2
    %fp4 = addr @target4
    %r2  = call @caller2(3, 10, %fp2)
    %r4  = call @caller4(1, 2, 3, 4, %fp4)
    %sum = add.i16 %r2, %r4 [wrap]
    %res = zext.i32 %sum
    ret %res
}
