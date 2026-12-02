target "riscv64-unknown-elf"

// Regression test: RV64 Pass 1c must check full 64-bit entry constants for i64 IVs
// instead of truncating to 32-bit (4294967296 != 0).
func @loop_i64_init() -> i32 noinline nounwind {
.entry:
    jmp .loop(4294967296, 0)

.loop(%iv: i64, %cnt: i32):
    %c1 = add.i32 %cnt, 1 [wrap]
    %v_add = add.i64 %iv, 1 [wrap]
    %v_trunc = trunc.i8 %v_add
    %v_next = zext.i64 %v_trunc
    %cmp = cmp_lt_u.i64 %v_next, 5
    br %cmp, .loop(%v_next, %c1), .done(%c1)

.done(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @loop_i64_init()
    %ok = cmp_eq.i32 %r, 5
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
