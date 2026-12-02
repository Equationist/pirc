target "riscv64-unknown-elf"

// Regression test: RV64 Pass 2a-2 forward extension-mask fixpoint must converge
// past 16 iterations (or fall back conservatively) so non-sext32 block params
// do not optimistically retain RV64_EXT_SEXT32.
func @shift_ext(%n: i32, %dirty: i32 zeroext) -> i32 noinline nounwind {
.entry:
    jmp .loop(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, %dirty)

.loop(%i: i32, %p0: i32, %p1: i32, %p2: i32, %p3: i32, %p4: i32, %p5: i32, %p6: i32, %p7: i32, %p8: i32, %p9: i32, %p10: i32, %p11: i32, %p12: i32, %p13: i32, %p14: i32, %p15: i32, %p16: i32, %p17: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit, .body

.body:
    %i1 = add.i32 %i, 1 [wrap]
    jmp .loop(%i1, %p1, %p2, %p3, %p4, %p5, %p6, %p7, %p8, %p9, %p10, %p11, %p12, %p13, %p14, %p15, %p16, %p17, %dirty)

.exit:
    %lt = cmp_lt_s.i32 %p0, 0
    %r = zext.i32 %lt
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @shift_ext(20, 2147483648)
    %ok = cmp_eq.i32 %r, 1
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
