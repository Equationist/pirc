target "riscv64-unknown-elf"

// Regression test: RV64 Pass 1c must not eliminate sext(trunc_W(iv + 1)) when
// the loop bound comparison is unsigned (cmp_lt_u / cmp_ge_u).
func @loop_sext_cmpu(%lim8: i8) -> i32 noinline nounwind {
.entry:
    %lim = sext.i32 %lim8
    jmp .loop(126, 0)

.loop(%iv: i32, %acc: i32):
    %a1 = add.i32 %acc, %iv [wrap]
    %v_add = add.i32 %iv, 1 [wrap]
    %v_trunc = trunc.i8 %v_add
    %v_next = sext.i32 %v_trunc
    %c = cmp_lt_u.i32 %v_next, %lim
    br %c, .loop(%v_next, %a1), .done(%a1)

.done(%res: i32):
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r = call @loop_sext_cmpu(-128)
    %m = and.i32 %r, 127
    %ok = cmp_eq.i32 %m, 125
    br %ok, .pass, .fail
.pass:
    ret 0
.fail:
    ret 1
}
