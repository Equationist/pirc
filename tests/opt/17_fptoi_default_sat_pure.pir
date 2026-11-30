// OPT_LEVEL: -O2
// EXPECT_RET: 42
// EXPECT_HOIST_BEFORE: .loop fptosi
target "aarch64-apple-darwin"

func @sum_fptosi(%x: f64, %n: i32) -> i32 nounwind {
.entry:
    jmp .loop(0, 0)

.loop(%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, .exit(%acc), .body(%i, %acc)

.body(%bi: i32, %bacc: i32):
    // Default (flagless) fptosi is [sat] — pure and hoistable out of loop!
    %v = fptosi.i32 %x
    %nacc = add.i32 %bacc, %v
    %ni = add.i32 %bi, 1
    jmp .loop(%ni, %nacc)

.exit(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" {
.entry:
    %r = call @sum_fptosi(6.9, 7)
    ret %r
}
