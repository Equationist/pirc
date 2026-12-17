.target "riscv32ec-unknown-elf"

.sig @fn8_sig (i32, i32, i32, i32, i32, i32, i32, i32) : i32, cc "c", nounwind
.sig @fn_self_sig (ptr, i32, i32, i32, i32, i32, i32) : i32, cc "c", nounwind

; Tests ILP32E 6 GP arg regs (a0..a5) + 4B stack spill for args 7..10
.proc @sum10 (%a0: i32, %a1: i32, %a2: i32, %a3: i32, %a4: i32, %a5: i32, %a6: i32, %a7: i32, %a8: i32, %a9: i32) : i32, cc "c", nounwind
entry:
    %w1 = mul.i32 %a1, 2
    %w2 = mul.i32 %a2, 3
    %w3 = mul.i32 %a3, 4
    %w4 = mul.i32 %a4, 5
    %w5 = mul.i32 %a5, 6
    %w6 = mul.i32 %a6, 7
    %w7 = mul.i32 %a7, 8
    %w8 = mul.i32 %a8, 9
    %w9 = mul.i32 %a9, 10
    %s0 = add.i32 %a0, %w1
    %s1 = add.i32 %s0, %w2
    %s2 = add.i32 %s1, %w3
    %s3 = add.i32 %s2, %w4
    %s4 = add.i32 %s3, %w5
    %s5 = add.i32 %s4, %w6
    %s6 = add.i32 %s5, %w7
    %s7 = add.i32 %s6, %w8
    %s8 = add.i32 %s7, %w9
    ret %s8
.endproc

; Tests mixed i32 + i64 across the 6-register ILP32E boundary:
; a0=%a, a1=%b, a2=%c, a3=%d, a4=%e, a5=lo(%x64), sp+0=hi(%x64), sp+4=%f, sp+8=%y64 (4B aligned!)
.proc @mix64_args (%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %x: i64, %f: i32, %y: i64) : i64, cc "c", nounwind
entry:
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %c, %d
    %s3 = add.i32 %e, %f
    %s12 = add.i32 %s1, %s2
    %sall = add.i32 %s12, %s3
    %s64 = sext.i64 %sall
    %xy = add.i64 %x, %y
    %r = add.i64 %xy, %s64
    ret %r
.endproc

; Heavy 16-register pressure: 12 live values across arithmetic and a helper call
.proc @helper_id (%v: i32) : i32, cc "c", nounwind
entry:
    %r = xor.i32 %v, 17
    ret %r
.endproc

.proc @pressure12 (%x: i32) : i32, cc "c", nounwind
entry:
    %v0 = add.i32 %x, 1
    %v1 = add.i32 %x, 2
    %v2 = add.i32 %x, 3
    %v3 = add.i32 %x, 5
    %v4 = add.i32 %x, 7
    %v5 = add.i32 %x, 11
    %v6 = add.i32 %x, 13
    %v7 = add.i32 %x, 17
    %v8 = add.i32 %x, 19
    %v9 = add.i32 %x, 23
    %v10 = add.i32 %x, 29
    %v11 = add.i32 %x, 31
    %h = call @helper_id(%v5)
    %t0 = add.i32 %v0, %v1
    %t1 = add.i32 %v2, %v3
    %t2 = add.i32 %v4, %v5
    %t3 = add.i32 %v6, %v7
    %t4 = add.i32 %v8, %v9
    %t5 = add.i32 %v10, %v11
    %u0 = add.i32 %t0, %t1
    %u1 = add.i32 %t2, %t3
    %u2 = add.i32 %t4, %t5
    %w0 = add.i32 %u0, %u1
    %w1 = add.i32 %w0, %u2
    %res = add.i32 %w1, %h
    ret %res
.endproc

.proc @ind_callee8 (%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32, %g: i32, %h: i32) : i32, cc "c", nounwind
entry:
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %c, %d
    %s3 = add.i32 %e, %f
    %s4 = add.i32 %g, %h
    %t1 = add.i32 %s1, %s2
    %t2 = add.i32 %s3, %s4
    %r = add.i32 %t1, %t2
    ret %r
.endproc

.proc @ind_self (%self: ptr, %a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32) : i32, cc "c", nounwind
entry:
    %nz = cmp_ne.ptr %self, 0
    %ni = zext.i32 %nz
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %c, %d
    %s3 = add.i32 %e, %f
    %t1 = add.i32 %s1, %s2
    %t2 = add.i32 %t1, %s3
    %r = add.i32 %t2, %ni
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    ; sum(i*i for i=1..10) = 385
    %r1 = call @sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)
    %ok1 = cmp_eq.i32 %r1, 385
    br %ok1, t2, fail1
t2:
    %x64 = const.i64 4294967306
    %y64 = const.i64 8589934602
    %r2 = call @mix64_args(1, 2, 3, 4, 5, %x64, 6, %y64)
    %exp2 = const.i64 12884901929
    %ok2 = cmp_eq.i64 %r2, %exp2
    br %ok2, t3, fail2
t3:
    ; x=10: 12*10 + (1+2+3+5+7+11+13+17+19+23+29+31) = 120 + 161 = 281; helper(21) = 21^17 = 4 -> 285
    %r3 = call @pressure12(10)
    %ok3 = cmp_eq.i32 %r3, 285
    br %ok3, t4, fail3
t4:
    %fp8 = addr @ind_callee8
    %r4 = call_indirect @fn8_sig, %fp8(10, 20, 30, 40, 50, 60, 70, 80)
    %ok4 = cmp_eq.i32 %r4, 360
    br %ok4, t5, fail4
t5:
    ; Pass function pointer to itself alongside 6 extra args (a0..a5 + sp+0)
    %fps = addr @ind_self
    %r5 = call_indirect @fn_self_sig, %fps(%fps, 1, 2, 3, 4, 5, 6)
    %ok5 = cmp_eq.i32 %r5, 22
    br %ok5, pass, fail5
fail1:
    ret 1
fail2:
    ret 2
fail3:
    ret 3
fail4:
    ret 4
fail5:
    ret 5
pass:
    ret 0
.endproc
