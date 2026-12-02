target "riscv64-unknown-elf"

// Regression test: RV64 xor-select fusion must preserve SEXT32 when K is i32 zeroext,
// and Pass 2a-2 must not claim ZEXT32 on i32 bitwise ops that emit sign-extending addiw.
func @xor_select_sext(%c: i32, %fv: i32, %k: i32 zeroext) -> i32 noinline nounwind {
.entry:
    %cond = cmp_ne.i32 %c, 0
    %x = xor.i32 %fv, %k
    %s = select.i32 %cond, %x, %fv
    %lt = cmp_lt_s.i32 %s, 0
    %r = zext.i32 %lt
    ret %r
}

func @xor_zext32_cmpu(%a: i32 zeroext, %b: i32 zeroext) -> i32 noinline nounwind {
.entry:
    %x = xor.i32 %a, %b
    %lt = cmp_lt_u.i32 %x, 2147483650
    %r = zext.i32 %lt
    ret %r
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r1 = call @xor_select_sext(1, 1, 2147483648)
    %ok1 = cmp_eq.i32 %r1, 1
    br %ok1, .t2, .f1
.t2:
    %r2 = call @xor_zext32_cmpu(2147483648, 1)
    %ok2 = cmp_eq.i32 %r2, 1
    br %ok2, .pass, .f2
.pass:
    ret 0
.f1:
    ret 1
.f2:
    ret 2
}
