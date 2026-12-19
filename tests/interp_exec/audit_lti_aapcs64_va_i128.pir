; MODE: HIR
; EXPECT_RET: 0
; Regression: Linux AAPCS64 va_start in interpreter must align 16B GP varargs,
; handle spilled GP varargs without splitting across gr_aid/stk_aid, and
; respect fixed-parameter abi_stack_align / abi_force_stack.
.target "aarch64-unknown-linux-gnu"

.proc @va_1fixed_i128 (%a0: i64, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %x = va_arg.i128 %ap
    %tail = va_arg.i64 %ap
    va_end %ap
    %lo = trunc.i64 %x
    %sh = shr.i128 %x, 64
    %hi = trunc.i64 %sh
    %c0 = cmp_eq.i64 %a0, 11
    %c1 = cmp_eq.i64 %lo, 0x0123456789ABCDEF
    %c2 = cmp_eq.i64 %hi, 0x1122334455667788
    %c3 = cmp_eq.i64 %tail, 77
    %k0 = and.i8 %c0, %c1
    %k1 = and.i8 %c2, %c3
    %ok = and.i8 %k0, %k1
    %rc = select.i32 %ok, 0, 1
    ret %rc
.endproc

.proc @va_7fixed_i128 (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, ...) : i32, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %x = va_arg.i128 %ap
    %tail = va_arg.i64 %ap
    va_end %ap
    %lo = trunc.i64 %x
    %sh = shr.i128 %x, 64
    %hi = trunc.i64 %sh
    %s0 = add.i64 %a0, %a1
    %s1 = add.i64 %s0, %a2
    %s2 = add.i64 %s1, %a3
    %s3 = add.i64 %s2, %a4
    %s4 = add.i64 %s3, %a5
    %sum = add.i64 %s4, %a6
    %c0 = cmp_eq.i64 %sum, 28
    %c1 = cmp_eq.i64 %lo, 0x76543210FEDCBA98
    %c2 = cmp_eq.i64 %hi, 0x0F1E2D3C4B5A6978
    %c3 = cmp_eq.i64 %tail, 99
    %k0 = and.i8 %c0, %c1
    %k1 = and.i8 %c2, %c3
    %ok = and.i8 %k0, %k1
    %rc = select.i32 %ok, 0, 2
    ret %rc
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; Case A: 1 fixed i64 + variadic i128 (odd GP reg -> must align to x2:x3)
    %hi_a64 = const.i64 0x1122334455667788
    %lo_a64 = const.i64 0x0123456789ABCDEF
    %hi_a = zext.i128 %hi_a64
    %hi_a_sh = shl.i128 %hi_a, 64
    %lo_a = zext.i128 %lo_a64
    %val_a = or.i128 %hi_a_sh, %lo_a
    %r1 = call @va_1fixed_i128(11, %val_a: i128, 77: i64)

    ; Case B: 7 fixed i64 + variadic i128 (only x7 left -> must spill whole i128 to stack)
    %hi_b64 = const.i64 0x0F1E2D3C4B5A6978
    %lo_b64 = const.i64 0x76543210FEDCBA98
    %hi_b = zext.i128 %hi_b64
    %hi_b_sh = shl.i128 %hi_b, 64
    %lo_b = zext.i128 %lo_b64
    %val_b = or.i128 %hi_b_sh, %lo_b
    %r2 = call @va_7fixed_i128(1, 2, 3, 4, 5, 6, 7, %val_b: i128, 99: i64)

    %res = or.i32 %r1, %r2
    ret %res
.endproc
