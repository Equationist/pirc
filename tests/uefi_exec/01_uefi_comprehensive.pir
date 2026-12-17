; Comprehensive UEFI smoke test for x86_64-unknown-uefi and aarch64-unknown-uefi.
; Exercises:
;   1. UEFI ConOut->OutputString & RuntimeServices->ResetSystem (EfiResetShutdown)
;   2. Arithmetic, loops, recursion, switch control flow
;   3. Floating-point (f64 / f32 / fsqrt / conversions)
;   4. Structs with byval(@T) and retbuf(@T)
;   5. Variadic functions (va_start / va_arg / va_end) with mixed GP/FP/stack args
;   6. Global pointer tables & indirect calls (PE32+ .reloc DIR64 base relocations)
;   7. Large stack frames > 8192B (inline 4KB stack probing, zero __chkstk refs)
;   8. .tls globals (initialized + zero-init) lowered to normal .data/.bss

.type @Big24, struct
    .field i64
    .field i64
    .field i64
.endtype

.type @Pair16, struct
    .field i64
    .field i64
.endtype

.sig @EfiOutputString (ptr, ptr) : i64, cc "c"
.sig @EfiResetSystem (i32, i64, i64, ptr) : void, cc "c"
.sig @BinOp (i64, i64) : i64, cc "c"

.rodata @str_banner, align 1
    .bytes "PIRC UEFI SMOKE TEST START\n\0"
.enddata
.rodata @str_c1, align 1
    .bytes "CHK1_ARITH_CTRL=OK\n\0"
.enddata
.rodata @str_c2, align 1
    .bytes "CHK2_FLOAT=OK\n\0"
.enddata
.rodata @str_c3, align 1
    .bytes "CHK3_STRUCT_ABI=OK\n\0"
.enddata
.rodata @str_c4, align 1
    .bytes "CHK4_VARARGS=OK\n\0"
.enddata
.rodata @str_c5, align 1
    .bytes "CHK5_RELOC_INDIR=OK\n\0"
.enddata
.rodata @str_c6, align 1
    .bytes "CHK6_BIG_STACK=OK\n\0"
.enddata
.rodata @str_c7, align 1
    .bytes "CHK7_TLS_FALLBACK=OK\n\0"
.enddata
.rodata @str_pass, align 1
    .bytes "UEFI_TEST_PASS\n\0"
.enddata
.rodata @str_fail, align 1
    .bytes "UEFI_TEST_FAIL\n\0"
.enddata

.data @g_magic_val, i64, align 8
    .i64 1337
.enddata

.data @g_bss_zero, i64, align 8
    .zero
.enddata

.data @g_data_ptr, ptr, align 8
    .ptr @g_magic_val
.enddata

.data @g_fn_table, align 8
    .ptr @op_add
    .ptr @op_mul
    .ptr @op_sub
.enddata

.tls @g_tls_init, i64, align 8
    .i64 42
.enddata

.tls @g_tls_zero, i64, align 8
    .zero
.enddata

.proc @op_add (%a: i64, %b: i64) : i64, cc "c", noinline, nounwind
entry:
    %r = add.i64 %a, %b
    ret %r
.endproc

.proc @op_mul (%a: i64, %b: i64) : i64, cc "c", noinline, nounwind
entry:
    %r = mul.i64 %a, %b
    ret %r
.endproc

.proc @op_sub (%a: i64, %b: i64) : i64, cc "c", noinline, nounwind
entry:
    %r = sub.i64 %a, %b
    ret %r
.endproc

.proc @uefi_puts_ascii (%con_out: ptr, %s: ptr) : void, cc "c", noinline, nounwind
entry:
    %u16 = alloca.ptr 256, align 2
    jmp loop(0, 0)
loop(%si: i64, %di: i64):
    %sp = ptr_add.i64 %s, %si
    %ch = load.i8 %sp, align 1
    %is_end = cmp_eq.i8 %ch, 0
    br %is_end, done, check_cap
check_cap:
    %room = cmp_lt_u.i64 %di, 124
    br %room, check_nl, done
check_nl:
    %is_nl = cmp_eq.i8 %ch, 10
    br %is_nl, emit_crlf, emit_ch
emit_crlf:
    %bo0 = shl.i64 %di, 1
    %dp0 = ptr_add.i64 %u16, %bo0
    store.i16 13, %dp0, align 2
    %di1 = add.i64 %di, 1
    %bo1 = shl.i64 %di1, 1
    %dp1 = ptr_add.i64 %u16, %bo1
    store.i16 10, %dp1, align 2
    %di2 = add.i64 %di1, 1
    %si_nl = add.i64 %si, 1
    jmp loop(%si_nl, %di2)
emit_ch:
    %wch = zext.i16 %ch
    %bo = shl.i64 %di, 1
    %dp = ptr_add.i64 %u16, %bo
    store.i16 %wch, %dp, align 2
    %di_n = add.i64 %di, 1
    %si_n = add.i64 %si, 1
    jmp loop(%si_n, %di_n)
done:
    %bo_end = shl.i64 %di, 1
    %dp_end = ptr_add.i64 %u16, %bo_end
    store.i16 0, %dp_end, align 2
    %fn_slot = ptr_add.i64 %con_out, 8
    %out_fn = load.ptr %fn_slot, align 8
    %_st = call_indirect @EfiOutputString, %out_fn(%con_out, %u16)
    ret
.endproc

.proc @uefi_shutdown (%sys_table: ptr) : void, cc "c", noinline, nounwind
entry:
    %rs_slot = ptr_add.i64 %sys_table, 88
    %rs = load.ptr %rs_slot, align 8
    %rst_slot = ptr_add.i64 %rs, 104
    %rst_fn = load.ptr %rst_slot, align 8
    %null_p = const.ptr 0
    call_indirect @EfiResetSystem, %rst_fn(2, 0, 0, %null_p)
    ret
.endproc

.proc @fib (%n: i64) : i64, noinline, nounwind
entry:
    %base = cmp_le_s.i64 %n, 1
    br %base, ret_n, rec
ret_n:
    ret %n
rec:
    %n1 = sub.i64 %n, 1
    %n2 = sub.i64 %n, 2
    %a = call @fib(%n1)
    %b = call @fib(%n2)
    %r = add.i64 %a, %b
    ret %r
.endproc

.proc @test_arith_ctrl () : i64, noinline, nounwind
entry:
    jmp sum_loop(1, 0)
sum_loop(%i: i64, %acc: i64):
    %done = cmp_gt_s.i64 %i, 100
    br %done, after_sum, sum_body
sum_body:
    %acc1 = add.i64 %acc, %i
    %i1 = add.i64 %i, 1
    jmp sum_loop(%i1, %acc1)
after_sum:
    ; acc == 5050
    %f15 = call @fib(15)
    ; fib(15) == 610
    %tag = rem_u.i64 %f15, 4
    switch.i64 %tag, sw_def
        .case 0, sw0
        .case 1, sw1
        .case 2, sw2
        .case 3, sw3
    .endswitch
sw0:
    jmp sw_join(10)
sw1:
    jmp sw_join(20)
sw2:
    jmp sw_join(30)
sw3:
    jmp sw_join(40)
sw_def:
    jmp sw_join(99)
sw_join(%sw_v: i64):
    ; 610 % 4 == 2 -> sw_v == 30
    %t0 = add.i64 %acc, %f15
    %res = add.i64 %t0, %sw_v
    ; 5050 + 610 + 30 == 5690
    ret %res
.endproc

.proc @test_float (%a: f64, %b: f64) : i64, noinline, nounwind
entry:
    %p = fmul.f64 %a, %b
    %q = fadd.f64 %p, 2.25
    %r = fsub.f64 %q, 1.25
    %sq = fsqrt.f64 81.0
    %tot = fadd.f64 %r, %sq
    %f32v = fptrunc.f32 %tot
    %back = fpext.f64 %f32v
    %iv = fptosi.i64 %back
    ret %iv
.endproc

.proc @make_big (%out: retbuf(@Big24), %a: i64, %b: i64, %c: i64) : void, cc "c", noinline, nounwind
entry:
    %p0 = field_ptr @Big24, %out, 0
    %p1 = field_ptr @Big24, %out, 1
    %p2 = field_ptr @Big24, %out, 2
    store.i64 %a, %p0, align 8
    store.i64 %b, %p1, align 8
    store.i64 %c, %p2, align 8
    ret
.endproc

.proc @sum_big (%s: byval(@Big24)) : i64, cc "c", noinline, nounwind
entry:
    %p0 = field_ptr @Big24, %s, 0
    %p1 = field_ptr @Big24, %s, 1
    %p2 = field_ptr @Big24, %s, 2
    %v0 = load.i64 %p0, align 8
    %v1 = load.i64 %p1, align 8
    %v2 = load.i64 %p2, align 8
    %t = add.i64 %v0, %v1
    %r = add.i64 %t, %v2
    ret %r
.endproc

.proc @make_pair (%out: retbuf(@Pair16), %a: i64, %b: i64) : void, cc "c", noinline, nounwind
entry:
    %p0 = field_ptr @Pair16, %out, 0
    %p1 = field_ptr @Pair16, %out, 1
    store.i64 %a, %p0, align 8
    store.i64 %b, %p1, align 8
    ret
.endproc

.proc @sum_pair (%s: byval(@Pair16)) : i64, cc "c", noinline, nounwind
entry:
    %p0 = field_ptr @Pair16, %s, 0
    %p1 = field_ptr @Pair16, %s, 1
    %v0 = load.i64 %p0, align 8
    %v1 = load.i64 %p1, align 8
    %r = add.i64 %v0, %v1
    ret %r
.endproc

.proc @va_sum (%n: i32, ...) : i64, cc "c", noinline, nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %i0 = va_arg.i32 %ap
    %d0 = va_arg.f64 %ap
    %i1 = va_arg.i64 %ap
    %d1 = va_arg.f64 %ap
    %i2 = va_arg.i64 %ap
    va_end %ap
    %a0 = sext.i64 %i0
    %a1 = fptosi.i64 %d0
    %a2 = fptosi.i64 %d1
    %s0 = add.i64 %a0, %a1
    %s1 = add.i64 %s0, %i1
    %s2 = add.i64 %s1, %a2
    %s3 = add.i64 %s2, %i2
    %nx = sext.i64 %n
    %res = add.i64 %s3, %nx
    ret %res
.endproc

.proc @test_reloc_indir () : i64, noinline, nounwind
entry:
    %tbl = addr @g_fn_table
    %fp0 = load.ptr %tbl, align 8
    %p1 = ptr_add.i64 %tbl, 8
    %fp1 = load.ptr %p1, align 8
    %p2 = ptr_add.i64 %tbl, 16
    %fp2 = load.ptr %p2, align 8
    %r0 = call_indirect @BinOp, %fp0(10, 25)
    %r1 = call_indirect @BinOp, %fp1(%r0, 3)
    %r2 = call_indirect @BinOp, %fp2(%r1, 5)
    ; ((10 + 25) * 3) - 5 == 100
    %dp_addr = addr @g_data_ptr
    %mp = load.ptr %dp_addr, align 8
    %mv = load.i64 %mp, align 8
    ; mv == 1337
    %bz_addr = addr @g_bss_zero
    %bz = load.i64 %bz_addr, align 8
    ; bz == 0
    %s0 = add.i64 %r2, %mv
    %res = add.i64 %s0, %bz
    ; 100 + 1337 + 0 == 1437
    ret %res
.endproc

.proc @big_stack_probe (%seed: i32) : i32, noinline, nounwind
entry:
    %buf = alloca.ptr 12288, align 16
    store.i32 %seed, %buf, align 4
    %p1 = ptr_add.i64 %buf, 4096
    %k1 = add.i32 %seed, 11
    store.i32 %k1, %p1, align 4
    %p2 = ptr_add.i64 %buf, 8192
    %k2 = add.i32 %seed, 22
    store.i32 %k2, %p2, align 4
    %p3 = ptr_add.i64 %buf, 12284
    %k3 = add.i32 %seed, 33
    store.i32 %k3, %p3, align 4
    %v0 = load.i32 %buf, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %v3 = load.i32 %p3, align 4
    %s0 = add.i32 %v0, %v1
    %s1 = add.i32 %s0, %v2
    %res = add.i32 %s1, %v3
    ret %res
.endproc

.proc @test_tls_fallback () : i64, noinline, nounwind
entry:
    %p_init = addr @g_tls_init
    %p_zero = addr @g_tls_zero
    %v_init = load.i64 %p_init, align 8
    %v_zero = load.i64 %p_zero, align 8
    %ok0 = cmp_eq.i64 %v_zero, 0
    br %ok0, step2, bad
step2:
    %n_init = add.i64 %v_init, 8
    store.i64 %n_init, %p_init, align 8
    store.i64 100, %p_zero, align 8
    %r0 = load.i64 %p_init, align 8
    %r1 = load.i64 %p_zero, align 8
    %res = add.i64 %r0, %r1
    ; (42 + 8) + 100 == 150
    ret %res
bad:
    ret -1
.endproc

.proc export @efi_main (%img_handle: ptr, %sys_table: ptr) : i64, cc "c", nounwind
entry:
    %con_slot = ptr_add.i64 %sys_table, 64
    %con_out = load.ptr %con_slot, align 8

    %s_ban = addr @str_banner
    call @uefi_puts_ascii(%con_out, %s_ban)

    ; Check 1: Arithmetic & control flow
    %c1 = call @test_arith_ctrl()
    %ok1 = cmp_eq.i64 %c1, 5690
    br %ok1, chk2, fail_out

chk2:
    %s1 = addr @str_c1
    call @uefi_puts_ascii(%con_out, %s1)
    ; Check 2: Floating-point (3.5 * 4.0 + 2.25 - 1.25 + sqrt(81.0) = 24.0)
    %c2 = call @test_float(3.5, 4.0)
    %ok2 = cmp_eq.i64 %c2, 24
    br %ok2, chk3, fail_out

chk3:
    %s2 = addr @str_c2
    call @uefi_puts_ascii(%con_out, %s2)
    ; Check 3: Structs / byval / retbuf
    %sb = alloca @Big24
    call @make_big(%sb, 100, 200, 300)
    %b_sum = call @sum_big(%sb)
    %sp = alloca @Pair16
    call @make_pair(%sp, 40, 60)
    %p_sum = call @sum_pair(%sp)
    %st_tot = add.i64 %b_sum, %p_sum
    %ok3 = cmp_eq.i64 %st_tot, 700
    br %ok3, chk4, fail_out

chk4:
    %s3 = addr @str_c3
    call @uefi_puts_ascii(%con_out, %s3)
    ; Check 4: Varargs (5 + 10 + 20 + 30 + 40 + 50 == 155)
    %va = call @va_sum(5, 10: i32, 20.0: f64, 30: i64, 40.0: f64, 50: i64)
    %ok4 = cmp_eq.i64 %va, 155
    br %ok4, chk5, fail_out

chk5:
    %s4 = addr @str_c4
    call @uefi_puts_ascii(%con_out, %s4)
    ; Check 5: Global pointer tables / indirect calls (.reloc DIR64)
    %c5 = call @test_reloc_indir()
    %ok5 = cmp_eq.i64 %c5, 1437
    br %ok5, chk6, fail_out

chk6:
    %s5 = addr @str_c5
    call @uefi_puts_ascii(%con_out, %s5)
    ; Check 6: Large stack frame > 8192B (inline stack probing, no __chkstk)
    ; 10 + 21 + 32 + 43 == 106
    %c6 = call @big_stack_probe(10)
    %ok6 = cmp_eq.i32 %c6, 106
    br %ok6, chk7, fail_out

chk7:
    %s6 = addr @str_c6
    call @uefi_puts_ascii(%con_out, %s6)
    ; Check 7: .tls fallback (non-TEB PC-relative .data/.bss)
    %c7 = call @test_tls_fallback()
    %ok7 = cmp_eq.i64 %c7, 150
    br %ok7, pass_out, fail_out

pass_out:
    %s7 = addr @str_c7
    call @uefi_puts_ascii(%con_out, %s7)
    %spass = addr @str_pass
    call @uefi_puts_ascii(%con_out, %spass)
    call @uefi_shutdown(%sys_table)
    ret 0

fail_out:
    %sfail = addr @str_fail
    call @uefi_puts_ascii(%con_out, %sfail)
    call @uefi_shutdown(%sys_table)
    ret 1
.endproc
