; Pre-release regression test for PPC64 ELFv2 backend:
;   1. Call with >= 10 args (stack overflow) BEFORE `alloca_dyn` must emit
;      MI_CALL_ADJ_DOWN/UP unconditionally so outgoing args do not clobber locals.
;   2. `alloca_dyn` with `align 64` must return a 64-byte aligned pointer and
;      preserve ELFv2 backchain across subsequent calls.
;   3. Variadic `f32` at slot >= 8 must store 8-byte double matching `va_arg.f64`.
.target "powerpc64le-unknown-elf"

.proc @sum10 (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, %a8: i64, %a9: i64) : i64, cc "c", nounwind, noinline
entry:
    %s0 = add.i64 %a0, %a1
    %s1 = add.i64 %s0, %a2
    %s2 = add.i64 %s1, %a3
    %s3 = add.i64 %s2, %a4
    %s4 = add.i64 %s3, %a5
    %s5 = add.i64 %s4, %a6
    %s6 = add.i64 %s5, %a7
    %s7 = add.i64 %s6, %a8
    %s8 = add.i64 %s7, %a9
    ret %s8
.endproc

.proc @touch_mem (%p: ptr, %v: i64) : i64, cc "c", nounwind, noinline
entry:
    store.i64 %v, %p, align 8
    %r = load.i64 %p, align 8
    ret %r
.endproc

.proc @call_before_alloca_and_align64 (%n: i64) : i64, cc "c", nounwind, noinline
entry:
    %loc = alloca.ptr 16, align 8
    store.i64 123456789, %loc, align 8
    %s1 = call @sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)
    %dyn = alloca_dyn %n, align 64
    %addr = ptrtoint.i64 %dyn
    %rem = and.i64 %addr, 63
    %aligned = cmp_eq.i64 %rem, 0
    br %aligned, ok_al, bad_al
bad_al:
    ret -1
ok_al:
    %w = call @touch_mem(%dyn, 777)
    %s2 = call @sum10(10, 20, 30, 40, 50, 60, 70, 80, 90, 100)
    %lv = load.i64 %loc, align 8
    %dv = load.i64 %dyn, align 8
    %t0 = add.i64 %s1, %s2
    %t1 = add.i64 %t0, %w
    %t2 = add.i64 %t1, %dv
    %t3 = add.i64 %t2, %lv
    ret %t3
.endproc

.proc @va_f32_slot8 (%a0: i64, %a1: i64, %a2: i64, %a3: i64, %a4: i64, %a5: i64, %a6: i64, %a7: i64, ...) : i32, cc "c", nounwind, noinline
entry:
    %ap = alloca va_list
    va_start %ap
    %d0 = va_arg.f64 %ap
    %d1 = va_arg.f64 %ap
    va_end %ap
    %sum = fadd.f64 %d0, %d1
    %iv = fptosi.i32 %sum
    %t0 = add.i64 %a0, %a7
    %t0i = trunc.i32 %t0
    %res = add.i32 %iv, %t0i
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @call_before_alloca_and_align64(48)
    ; 55 + 550 + 777 + 777 + 123456789 = 123458948
    %ok1 = cmp_eq.i64 %r1, 123458948
    br %ok1, t2, fail1
fail1:
    ret 1
t2:
    %f1 = const.f32 12.5
    %f2 = const.f32 29.5
    %r2 = call @va_f32_slot8(1, 2, 3, 4, 5, 6, 7, 8, %f1: f32, %f2: f32)
    ; (12.5 + 29.5) + (1 + 8) = 51
    %ok2 = cmp_eq.i32 %r2, 51
    br %ok2, pass, fail2
fail2:
    ret 2
pass:
    ret 0
.endproc
