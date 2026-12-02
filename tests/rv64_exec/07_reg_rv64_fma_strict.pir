target "riscv64-unknown-elf"

// Regression test: strict IEEE-754 fmul + fsub (without [fast]) must NOT fuse into fmsub.
func @fma_double_round(%a: f64, %b: f64, %c: f64) -> i32 noinline nounwind {
.entry:
    %p = fmul.f64 %a, %b
    %d = fsub.f64 %p, %c
    %nz = fcmp_one.f64 %d, 0.0
    %r = zext.i32 %nz
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %ab = const.i64 4607182418833571840
    %cb = const.i64 4607182418867126272
    %a = bitcast.f64 %ab
    %c = bitcast.f64 %cb
    %r = call @fma_double_round(%a, %a, %c)
    ret %r
}
