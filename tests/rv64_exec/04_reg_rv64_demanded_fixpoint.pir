target "riscv64-unknown-elf"

// Regression test: RV64 Pass 1d demanded-bits backward fixpoint must converge
// past 16 iterations (or fall back conservatively) so live subword zext is not elided.
func @shift_demanded(%n: i32, %x: i32) -> i32 noinline nounwind {
.entry:
    %b = trunc.i8 %x
    %z = zext.i32 %b
    jmp .loop(0, %z, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)

.loop(%i: i32, %p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32, %p5: i32, %p6: i32, %p7: i32, %p8: i32, %p9: i32, %p10: i32, %p11: i32, %p12: i32, %p13: i32, %p14: i32, %p15: i32, %p16: i32, %p17: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit, .body

.body:
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, 0, %p0, %p1, %p2, %p3, %p4, %p5, %p6, %p7, %p8, %p9, %p10, %p11, %p12, %p13, %p14, %p15, %p16)

.exit:
    %hi = shr.i32 %p17, 8 [mask]
    %r = and.i32 %hi, 255
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @shift_demanded(17, 300)
    ret %r
}
